/*
 * The camera for Darwin (cam=5): /dev/darwin-camera, which cameracaptured reads (userland/components/camera/src/camera_device.c). A sensor's
 * frames kept coming into a ring of places while somebody reads; the exposure and focus it is asked for set between frames; the sensor
 * switched when another is asked for; and with cam_fake=1 a chart drawn here instead, for a phone whose sensor is not known yet.
 */
#include "camera.h"

/*
 * The sensor's frames for a program (Darwin's camera stack in mediaserverd, libdarwin-media.dylib), for
 * as long as it holds /dev/darwin-camera open (sys/board/uapi/camera.h): the sensor powered up and
 * streaming at the first read after the open, everything down again at the last close, after
 * IDLE_MS without a read, and on any fault (and then for the rest of the run). The sequence is
 * cam=4's. The frames go into three places in turn (kernel memory, mapped page by page through the
 * SMMU): one the IFE writes, one a read may be copying, one ready.
 *
 * Which place the IFE writes: at each start of frame (RDI 0's SOF, polled every millisecond) the
 * address of the place for the frame after it goes to the write master, which takes it at the next
 * SOF (the register update is latched there): a whole frame's time to give it in, not the blanking
 * between two frames. Should no address be waiting at an SOF (the write master's frame increment is
 * 0 here: it then writes the frame where the last one went, not past it), that frame is counted as
 * written over -- and the one before it, done while no address was waiting, is dropped rather than
 * given to a read that would copy it while it is written over (place_written()). The exposure the
 * program asks for is written between two frames, after the address, in the sensor's group hold; it
 * counts from the second frame after.
 *
 * A picture for the host (DARWIN_CAMERA_KEEP: what the program made of a frame) goes into one
 * piece of memory the loader hands over after the run, as cam=3 and cam=4's frames do (the first generation's xl camera).
 */
#define RING                    3
#define PLACE_SPARE             (256u << 10)    /* room after each frame: some come longer than the mode's lines */
#define IDLE_MS                 1000
#define FRAME_TIMEOUT_MS        1500
#define EXPOSURE_MARGIN         40
#define GAIN_UNITY              (camera_hw->gain_unity)
#define GAIN_MAX                (camera_hw->gain_max)
#define FRAME_LINES_MAX         0xfff0
#define RDI0_SOF                (1u << 27)      /* IFE_IRQ_STATUS0 (cam_vfe_lite16x.h: sof_irq_mask of RDI 0) */
#define WM0_DONE                1u              /* BUS_IRQ_STATUS1 */

/* QUEUED: the address given for the next frame, which the IFE takes at the next SOF -- not a reader's to take meanwhile */
enum { PLACE_FREE, PLACE_WRITING, PLACE_READY, PLACE_READING, PLACE_QUEUED };

static LCK_GRP_DECLARE(darwin_lck_grp, "darwin-camera");
static LCK_MTX_DECLARE(darwin_lock, &darwin_lck_grp);
static struct {
	uint8_t         state;
	uint64_t        sequence, time;
	uint32_t        exposure_lines, gain, frame_lines;
} place[RING];
static vm_offset_t ring;
static uint64_t ring_bytes, ring_place_bytes;
static uint32_t ring_frame_bytes, darwin_odd_frames;
static const struct camera_tab_mode *darwin_mode;
static uint32_t darwin_mode_n, darwin_line_ns;
static volatile bool darwin_open, darwin_streaming, darwin_wanted;  /* open; frames coming; a read wants them */
#define DARWIN_OPEN_CHANNEL        ((void *)(uintptr_t)&darwin_open)  /* what a wait on darwin_open sleeps on: its address */
static bool darwin_woken;                       /* DARWIN_CAMERA_WAKE: the read waiting, or the next, answers EAGAIN (darwin_lock) */
static uint64_t darwin_last_read, darwin_given, darwin_frames_done, darwin_writes_late;
/*
 * Reads copying out of the ring now (camdev_read, which copies with darwin_lock let go): the ring is not freed
 * under them. Darwin 27's cameracaptured, asking for another sensor while a frame was being read, had the ring
 * taken away mid-copy and the kernel stopped on the cache maintenance of a page no longer there.
 */
static uint32_t darwin_readers;
static struct { uint32_t lines, gain, frame_lines; bool pending; uint32_t focus; bool focus_pending; } darwin_ask;
static struct { uint32_t lines, gain, frame_lines; uint64_t from; } darwin_now, darwin_next;
/*
 * The longest frame the sensor may be making now: the length in force, or a longer one written since and not yet
 * seen to have taken over -- what "no frame in its time" is measured by. darwin_now changes at the second frame
 * after a write (when the exposure shows in the pictures), but a sensor given a longer frame in a frame's blanking
 * may stretch that very blanking: the frame of 0xfff0 lines any process may ask for (1.7 s in a mode of 1300 lines
 * at 30 frames a second) was measured by the 33 ms one before it, given up on after 1.5 s, and the camera was gone
 * for the rest of the run.
 */
static uint32_t darwin_longest_lines;
/*
 * What the frames are (boot-arg cam_pattern=N): 0 the sensor's picture; 1 colour bars -- the sensor's own,
 * where its module file has a table for them (Android's "testPatternData"), else the CSID's; 2 the
 * CSID's colour bars (no sensor at all). The wide camera's module file has no colour bars of the
 * sensor's (its one test pattern table is empty), so cam_pattern=1 gives it the CSID's.
 */
enum { SOURCE_SENSOR, SOURCE_SENSOR_PATTERN, SOURCE_CSID_TPG };
static int darwin_source = SOURCE_SENSOR;
/* DARWIN_CAMERA_SENSOR: the sensor (and mode) to change to, taken between sessions */
static volatile unsigned darwin_switch_to;         /* 1 + the sensor's index; 0: none asked for */
static uint32_t darwin_switch_mode;

static uint64_t
darwin_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

/* exposure_lines, gain, frame_lines within what the sensor takes (frame_lines 0: the shortest that holds the exposure) */
static void
exposure_limits(uint32_t *lines, uint32_t *gain, uint32_t *frame_lines)
{
	uint32_t shortest = darwin_mode->frame_length;

	*gain = *gain < GAIN_UNITY ? GAIN_UNITY : *gain > GAIN_MAX ? GAIN_MAX : *gain;
	*lines = *lines < 4 ? 4 : *lines > FRAME_LINES_MAX - EXPOSURE_MARGIN ? FRAME_LINES_MAX - EXPOSURE_MARGIN : *lines;
	if (*frame_lines == 0) {
		*frame_lines = *lines + EXPOSURE_MARGIN > shortest ? *lines + EXPOSURE_MARGIN : shortest;
	}
	*frame_lines = *frame_lines < shortest ? shortest : *frame_lines > FRAME_LINES_MAX ? FRAME_LINES_MAX : *frame_lines;
	if (*lines > *frame_lines - EXPOSURE_MARGIN) {
		*lines = *frame_lines - EXPOSURE_MARGIN;
	}
}

/*
 * The exposure, gain and frame length, written the sensor's way in its group hold (its module file's
 * "holdon" and "holdoff" tables; the OV02B10's page 1 and its 0xfe = 2):
 *   SMIA      0x0340 frame length, 0x0202 coarse integration (lines), 0x0204 analog gain (32 is 1x)
 *   OV16A1Q   0x380e/0x380f frame length (VTS), 0x3500..0x3502 exposure (lines, 20 bits), 0x3508/0x3509
 *             gain (0x100 is 1x) -- the registers its tables set the first exposure in
 *   OV02B10   0x14/0x15 the frame's extra lines, 0x0e/0x0f exposure (lines), 0x22 gain (16 is 1x)
 */
/*
 * (a look, once a session) what a SMIA sensor says its frame is: FRAME_LENGTH_LINES 0x0340 and LINE_LENGTH_PCK
 * 0x0342 as it holds them, and its clock tree's dividers and multiplier (0x0300-0x030e) -- the wide camera's
 * 4000x3000 mode, 30 frames a second by its table, gave 17.5 (28.11): its line and frame at the table's pixel
 * clock of 933 MHz make 57 ms
 */
static void
smia_look(void)
{
	static const uint16_t regs[] = { 0x0340, 0x0342, 0x0300, 0x0302, 0x0304, 0x0306, 0x0308, 0x030a, 0x030c, 0x030e, 0x0202 };
	char line[256];
	size_t at = 0;

	if (camera_hw->regs != CAMERA_REGS_SMIA) {
		return;
	}
	for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		uint8_t where[2] = { (uint8_t)(regs[i] >> 8), (uint8_t)regs[i] }, v[2] = { 0, 0 };

		if (camera_i2c(&camera_cci_bus, camera_sensor_address(), where, 2, v, 2)) {
			at += (size_t)snprintf(line + at, sizeof(line) - at, " %04x=%u", regs[i], (unsigned)(v[0] << 8 | v[1]));
		} else {
			at += (size_t)snprintf(line + at, sizeof(line) - at, " %04x=?", regs[i]);
		}
	}
	say("camera: the %s sensor's timing as it holds it:%s\n", camera_hw->name, line);
}

static bool
exposure_write(uint32_t lines, uint32_t gain, uint32_t frame_lines)
{
	bool ok;

	switch (camera_hw->regs) {
	case CAMERA_REGS_SMIA:
		ok = camera_sensor_table("holdon") && camera_sensor_write(0x0340, (uint16_t)frame_lines, true) &&
		    camera_sensor_write(0x0202, (uint16_t)lines, true) &&
		    camera_sensor_write(0x0204, (uint16_t)gain, true) && camera_sensor_table("holdoff");
		break;
	case CAMERA_REGS_OV16:
		ok = camera_sensor_table("holdon") && camera_sensor_write(0x380e, (uint16_t)(frame_lines >> 8), false) &&
		    camera_sensor_write(0x380f, (uint16_t)(frame_lines & 0xff), false) &&
		    camera_sensor_write(0x3500, (uint16_t)(lines >> 16 & 0xf),
		    false) && camera_sensor_write(0x3501, (uint16_t)(lines >> 8 & 0xff), false) &&
		    camera_sensor_write(0x3502, (uint16_t)(lines & 0xff),
		    false) && camera_sensor_write(0x3508, (uint16_t)(gain >> 8 & 0x1f), false) &&
		    camera_sensor_write(0x3509, (uint16_t)(gain & 0xff), false) && camera_sensor_table("holdoff");
		break;
	default: {
		uint32_t extra = frame_lines - darwin_mode->frame_length;

		ok = camera_sensor_write(0xfd, 0x01, false) && camera_sensor_write(0x14, (uint16_t)(extra >> 8), false) &&
		    camera_sensor_write(0x15, (uint16_t)(extra & 0xff), false) &&
		    camera_sensor_write(0x0e, (uint16_t)(lines >> 8), false) &&
		    camera_sensor_write(0x0f, (uint16_t)(lines & 0xff), false) && camera_sensor_write(0x22, (uint16_t)gain, false) &&
		    camera_sensor_write(0xfe, 0x02, false) && camera_sensor_write(0xfd, 0x00, false);
		break;
	}
	}
	if (!ok) {
		camera_give_up("a sensor write nobody acknowledged");
		return false;
	}
	return true;
}

static void
ring_free(void)
{
	lck_mtx_lock(&darwin_lock);
	while (darwin_readers > 0) {
		(void)msleep(&darwin_readers, &darwin_lock, PZERO, "darwin-camera-readers", NULL);
	}
	lck_mtx_unlock(&darwin_lock);
	if (ring != 0) {
		kmem_free(kernel_map, ring, ring_bytes);
		ring = 0;
	}
	camera_frames = 0;
	camera_frames_bytes = 0;
}

static bool
ring_alloc(uint32_t frame_bytes)
{
	ring_frame_bytes = frame_bytes;
	ring_place_bytes = round_page(frame_bytes) + PLACE_SPARE;
	ring_bytes = RING * ring_place_bytes;
	if (kmem_alloc(kernel_map, &ring, ring_bytes, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		say("camera: no memory for %u frames (%llu KB)\n", RING, ring_bytes >> 10);
		ring = 0;
		return false;
	}
	darwin_cache_flush(ring, ring + ring_bytes);
	camera_frames = ring;                  /* (what smmu_up() maps) */
	camera_frames_bytes = ring_bytes;
	return true;
}

/* the sensor was sent its "on" in this session: its "off" is due at the end (not to a sensor a start left before it) */
static bool darwin_sensor_on;

/* The session's end, whatever ended it: the sensor's "off", the blocks, the supplies, the memory. */
static void
darwin_stop(const char *why)
{
	lck_mtx_lock(&darwin_lock);
	darwin_streaming = false;
	for (int i = 0; i < RING; i++) {
		place[i].state = PLACE_FREE;
	}
	lck_mtx_unlock(&darwin_lock);
	wakeup(&darwin_frames_done);
	if (!camera_broken && darwin_sensor_on && darwin_source != SOURCE_CSID_TPG) {
		(void)camera_sensor_table("off");
	}
	darwin_sensor_on = false;
	camera_af_down();
	/* (only when the paths were set up: a start that failed before them -- a PMIC that did not answer -- has no CSID mapped) */
	if (camera_csid_running || camera_ife_running) {
		camera_show_paths("at the end");
	}
	(void)camera_smmu_faults();
	camera_csiphy_down();
	camera_titan_down();
	camera_power_down();
	ring_free();
	say("camera: the frames for Darwin stopped (%s): %llu done, %llu given, %llu written over\n", why, darwin_frames_done,
	    darwin_given, darwin_writes_late);
}

/*
 * The places at the IFE's end of a frame and at its start of one (darwin_lock held). `writing' is the place
 * the IFE writes in; `next' the one whose address it was given at the last SOF for the frame after (-1: none was
 * free, every other place a reader's). Without one the IFE writes the next frame where it wrote this one: so a
 * frame done then is dropped, not given to a reader who would copy it while it is written over, and a place a
 * reader holds is never taken back from it.
 */
static bool
place_written(int writing, int next)
{
	if (next < 0 || place[writing].state != PLACE_WRITING) {
		return false;
	}
	place[writing].state = PLACE_READY;
	place[writing].sequence = darwin_frames_done;
	place[writing].time = mach_absolute_time();
	place[writing].exposure_lines = darwin_now.lines;
	place[writing].gain = darwin_now.gain;
	place[writing].frame_lines = darwin_now.frame_lines;
	return true;
}

static void
place_started(int *writing, int *next)
{
	if (*next >= 0) {
		*writing = *next;       /* (the address given at the last SOF, taken at this one) */
		*next = -1;
	} else {
		darwin_writes_late++;   /* no address waiting: this frame goes where the last one went */
	}
	if (place[*writing].state != PLACE_READING) {
		place[*writing].state = PLACE_WRITING;
	}
	/* the address for the frame after this one, taken at the next SOF: a whole frame's time to give it in */
	for (int i = 0; i < RING; i++) {
		int c = (*writing + 1 + i) % RING;

		if (c != *writing && place[c].state != PLACE_READING && (*next < 0 || place[c].sequence < place[*next].sequence)) {
			*next = c;
		}
	}
	if (*next >= 0) {
		place[*next].state = PLACE_QUEUED;      /* (a reader that came now would read what the IFE writes over) */
	}
}

static const char *darwin_res(void);

static bool
darwin_start(void)
{
	uint32_t lines, gain, frame_lines;

	darwin_frames_done = darwin_given = darwin_writes_late = 0;
	darwin_odd_frames = 0;
	if (!ring_alloc(RAW10_STRIDE(darwin_mode->width) * darwin_mode->height)) {
		return false;
	}
	if (darwin_source == SOURCE_CSID_TPG) {
		/* the CSID's colour bars in the mode's size, as cam=3 makes them: no sensor, no CSIPHY */
		if (!camera_titan_up() || !camera_smmu_up() || !camera_csid_reset() ||
		    !camera_csid_config(-1, 4, 0x3210, TPG_VC, darwin_mode->width, darwin_mode->height, false) ||
		    !camera_ife_config(CAMERA_FRAME_ADDRESSES, ring_frame_bytes, 0) || !camera_tpg_start()) {
			return false;
		}
		lck_mtx_lock(&darwin_lock);
		for (int i = 0; i < RING; i++) {
			place[i].state = PLACE_FREE;
			place[i].sequence = 0;            /* (numbered afresh: see the SOF's choice of the next place) */
		}
		place[0].state = PLACE_WRITING;
		lck_mtx_unlock(&darwin_lock);
		darwin_now.lines = darwin_next.lines = darwin_mode->frame_length - EXPOSURE_MARGIN;
		darwin_now.gain = darwin_next.gain = GAIN_UNITY;
		darwin_now.frame_lines = darwin_next.frame_lines = darwin_mode->frame_length;
		darwin_next.from = 0;
		say("camera: the frames for Darwin: the CSID's colour bars, %ux%u (no sensor)\n", darwin_mode->width,
		    darwin_mode->height);
		return true;
	}
	if (!camera_power_up() || !camera_healthy() || !camera_read_chip_id() || !camera_sensor_table("init") ||
	    !camera_sensor_table(darwin_res()) || !camera_healthy() ||
	    !camera_titan_up() || !camera_smmu_up() || !camera_csid_reset() ||
	    !camera_csid_config((int)camera_hw->csiphy, darwin_mode->lanes,
	    camera_tab->lane_assign & ((1u << (4 * darwin_mode->lanes)) - 1), 0, darwin_mode->width,
	    darwin_mode->height, darwin_mode->cphy != 0) || !camera_ife_config(CAMERA_FRAME_ADDRESSES, ring_frame_bytes, 0) ||
	    !camera_csiphy_up(darwin_mode->lanes, darwin_mode->cphy != 0, camera_tab->lane_assign, darwin_mode->settle,
	    (uint64_t)darwin_mode->pixel_clock * 10 / darwin_mode->lanes)) {
		return false;
	}
	if (darwin_source == SOURCE_SENSOR_PATTERN && !camera_sensor_table("tpgon")) {
		return false;
	}
	lck_mtx_lock(&darwin_lock);
	for (int i = 0; i < RING; i++) {
		place[i].state = PLACE_FREE;
		place[i].sequence = 0;            /* (numbered afresh: see the SOF's choice of the next place) */
	}
	place[0].state = PLACE_WRITING;
	lines = darwin_ask.lines;
	gain = darwin_ask.gain;
	frame_lines = darwin_ask.frame_lines;
	darwin_ask.pending = false;
	lck_mtx_unlock(&darwin_lock);
	exposure_limits(&lines, &gain, &frame_lines);
	darwin_sensor_on = true;
	if (!camera_sensor_table("on") || !exposure_write(lines, gain, frame_lines)) {
		return false;
	}
	camera_af_up(darwin_source == SOURCE_SENSOR);
	darwin_now.lines = darwin_next.lines = lines;
	darwin_now.gain = darwin_next.gain = gain;
	darwin_now.frame_lines = darwin_next.frame_lines = frame_lines;
	darwin_next.from = 0;
	say("camera: the frames for Darwin: mode %u, %ux%u, %u lines of %u ns a frame at the shortest; exposure %u lines, gain %#x, "
	    "frame %u lines\n", darwin_mode_n, darwin_mode->width, darwin_mode->height, darwin_mode->frame_length, darwin_line_ns,
	    lines, gain, frame_lines);
	return true;
}

/*
 * The sensor and mode of the last session that started: where serve_darwin() goes back to when another does not
 * start (with no fault: no memory for its frames, a table it has not), rather than give the camera up for the run.
 */
static bool darwin_started;
static unsigned darwin_started_sensor;
static uint32_t darwin_started_mode;

/* A session, until it ends; false when it did not start without a fault (everything is down again, nothing given up). */
static bool
darwin_session(void)
{
	int writing = 0, next = 0;      /* (place 0's address is the write master's from ife_config(): taken at the first SOF) */
	uint64_t last_frame;

	if (!darwin_start()) {
		darwin_stop("it did not start");
		return camera_broken;
	}
	darwin_started = true;
	darwin_started_sensor = camera_hw_index;
	darwin_started_mode = darwin_mode_n;
	darwin_longest_lines = darwin_now.frame_lines;
	last_frame = darwin_ms();
	camera_put(camera_ife, "IFE", IFE_IRQ_CLEAR0, 0xffffffff, false);
	camera_put(camera_ife, "IFE", IFE_IRQ_GLOBAL_CLEAR, 1, false);
	lck_mtx_lock(&darwin_lock);
	darwin_streaming = true;
	darwin_last_read = darwin_ms();
	lck_mtx_unlock(&darwin_lock);
	while (!camera_broken && darwin_open && darwin_switch_to == 0) {
		uint32_t top, bus;
		uint64_t now;

		wait_ms(1);
		now = darwin_ms();
		top = rd(camera_ife + IFE_IRQ_STATUS0);
		bus = rd(camera_ife + BUS_IRQ_STATUS1);
		if (!(top & RDI0_SOF) && !(bus & WM0_DONE)) {
			/*
			 * (no frame for 1.5 s, or for two frames' time where Darwin asked for frames that long: a frame length
			 * any process may ask for is not to give the camera up for the rest of the run)
			 */
			if (now - last_frame > MAX(FRAME_TIMEOUT_MS, 2 * (uint64_t)darwin_longest_lines * darwin_line_ns / 1000000)) {
				camera_show_paths("no frame");
				camera_give_up("no frame in its time");
				break;
			}
			if (now - darwin_last_read > IDLE_MS) {
				break;
			}
			continue;
		}
		camera_put(camera_ife, "IFE", IFE_IRQ_CLEAR0, top & RDI0_SOF, false);
		camera_put(camera_ife, "IFE", IFE_IRQ_GLOBAL_CLEAR, 1, false);
		camera_put(camera_ife, "IFE", BUS_IRQ_CLEAR1, bus & WM0_DONE, false);
		camera_put(camera_ife, "IFE", BUS_IRQ_GLOBAL_CLEAR, 1, false);
		lck_mtx_lock(&darwin_lock);
		if (bus & WM0_DONE) {
			uint32_t ping = rd(camera_csid + CSID_RDI0_BYTES_PING), pong = rd(camera_csid + CSID_RDI0_BYTES_PONG);
			uint32_t data = darwin_mode->width * 10 / 8 * darwin_mode->height;

			last_frame = now;
			darwin_frames_done++;
			{
				static uint64_t first_at, from_frame;
				uint64_t t = mach_absolute_time();

				if (darwin_frames_done <= 1 || first_at == 0) {
					first_at = t;
					from_frame = darwin_frames_done;
				} else if (darwin_frames_done - from_frame == 150) {
					uint64_t ns;

					absolutetime_to_nanoseconds(t - first_at, &ns);
					say("camera: 150 frames in %llu ms: one every %llu us\n", ns / 1000000, ns / 150000);
					first_at = t;
					from_frame = darwin_frames_done;
				}
			}
			if (darwin_frames_done == 60) {
				smia_look();
			}
			if ((ping != data || (pong != data && darwin_frames_done > 1)) && darwin_odd_frames++ < 8) {
				say("camera: frame %llu: the CSID counted %u and %u bytes (the mode's frame is %u)\n",
				    darwin_frames_done, ping, pong, data);
			}
			if (darwin_frames_done >= darwin_next.from && darwin_next.from != 0) {
				darwin_now = darwin_next;
				darwin_next.from = 0;
				/* (the last written has taken over: none other is to come) */
				darwin_longest_lines = darwin_now.frame_lines;
			}
			(void)place_written(writing, next);
		}
		if (top & RDI0_SOF) {
			place_started(&writing, &next);
			if (next >= 0) {
				camera_put(camera_ife, "IFE", WM0_IMAGE_ADDR,
				    (uint32_t)(CAMERA_FRAME_ADDRESSES + (uint64_t)next * ring_place_bytes), false);
				camera_put(camera_ife, "IFE", IFE_REG_UPDATE, 0x2, false);
			}
		}
		bool ask = (bus & WM0_DONE) && darwin_ask.pending, focus = (bus & WM0_DONE) && darwin_ask.focus_pending;
		uint32_t lines = darwin_ask.lines, gain = darwin_ask.gain, frame_lines = darwin_ask.frame_lines,
		    position = darwin_ask.focus;

		darwin_ask.pending = darwin_ask.pending && !ask;
		darwin_ask.focus_pending = darwin_ask.focus_pending && !focus;
		lck_mtx_unlock(&darwin_lock);
		if (focus) {
			camera_af_move(position);
		}
		if (bus & WM0_DONE) {
			wakeup(&darwin_frames_done);
		}
		if (ask && darwin_source != SOURCE_CSID_TPG) {
			exposure_limits(&lines, &gain, &frame_lines);
			if (lines != darwin_now.lines || gain != darwin_now.gain || frame_lines != darwin_now.frame_lines) {
				if (!exposure_write(lines, gain, frame_lines)) {
					break;
				}
				darwin_next.lines = lines;
				darwin_next.gain = gain;
				darwin_next.frame_lines = frame_lines;
				darwin_next.from = darwin_frames_done + 2;
				darwin_longest_lines = MAX(darwin_longest_lines, frame_lines);
			}
		}
		if ((bus & WM0_DONE) && darwin_frames_done % 30 == 0) {
			if (!camera_healthy()) {
				break;
			}
			if (camera_smmu_faults()) {
				camera_give_up("the SMMU refused the IFE");
				break;
			}
			if (darwin_frames_done == 30 || darwin_frames_done % 900 == 0) {
				camera_show_paths("streaming");
			}
		}
	}
	darwin_stop(camera_broken ? "a fault" : !darwin_open ? "closed" : darwin_switch_to != 0 ? "another sensor asked for"
	    : "nobody reads");
	return true;
}

/*
 * cam_fake=1 (with cam=5; for QEMU): /dev/darwin-camera without the phone's camera. The sessions,
 * sensors, modes and frame headers are cam=5's, from the same tables in fw/, but nothing of the phone
 * is touched: the frames are a colour chart made here -- eight bars (white, beige, red, yellow, green,
 * cyan, blue, 18 % grey) over a grey ramp -- in RAW10 in the sensor's own Bayer order, as bright as the
 * exposure asked for makes them, so that everything above the kernel (the ISP of camera_test and of
 * the media library, the capture graph, Camera.app) runs as it does on the phone and has a known
 * picture to show. cam_fake_fps: frames a second (default 5: QEMU's processor is slow).
 */
bool camera_fake;

/* the bars' linear reflectance, R, G, B in thousandths */
static const uint16_t fake_bars[8][3] = {
	{ 900, 900, 900 }, { 730, 550, 300 }, { 600, 50, 50 }, { 750, 650, 50 },
	{ 80, 450, 100 }, { 50, 500, 600 }, { 50, 100, 550 }, { 180, 180, 180 },
};

/* one line of the chart, RAW10: `ramp' the grey ramp's, else the bars'; `odd' the second line of the cells */
static void
fake_line(uint8_t *out, uint32_t width, bool odd, bool ramp, uint64_t light)
{
	static const int red[4] = { 0, 1, 2, 3 }, blue[4] = { 3, 2, 1, 0 };
	int r = red[camera_hw->bayer & 3], b = blue[camera_hw->bayer & 3];
	uint32_t v[4];

	for (uint32_t x = 0; x < width; x += 4) {
		for (int i = 0; i < 4; i++) {
			uint32_t px = x + (uint32_t)i, site = (odd ? 2u : 0u) + (px & 1),
			    c = site == (uint32_t)r ? 0 : site == (uint32_t)b ? 2 : 1;
			uint64_t refl = ramp ? (uint64_t)px * 1000 / width : fake_bars[px * 8 / width][c];
			/*
			 * (2/15 of a 10-bit step per thousandth of reflectance and line at 1x: 18 % grey at AE's 15 % of white near
			 * 6000)
			 */
			uint64_t value = 64 + refl * light * 2 / 15000;

			v[i] = value > 1023 ? 1023 : (uint32_t)value;
		}
		uint8_t *g = out + (x / 4) * 5;

		g[0] = (uint8_t)(v[0] >> 2);
		g[1] = (uint8_t)(v[1] >> 2);
		g[2] = (uint8_t)(v[2] >> 2);
		g[3] = (uint8_t)(v[3] >> 2);
		g[4] = (uint8_t)((v[0] & 3) | (v[1] & 3) << 2 | (v[2] & 3) << 4 | (v[3] & 3) << 6);
	}
}

/* place p filled with the chart as an exposure of `lines' at `gain' shows it */
static void
fake_fill(int p, uint32_t lines, uint32_t gain)
{
	uint8_t *at = (uint8_t *)(ring + (uint64_t)p * ring_place_bytes);
	uint32_t width = darwin_mode->width, height = darwin_mode->height, stride = RAW10_STRIDE(width),
	    ramp_from = height * 3 / 4 & ~1u;
	uint64_t light = (uint64_t)lines * gain / GAIN_UNITY;

	fake_line(at, width, false, false, light);
	fake_line(at + stride, width, true, false, light);
	fake_line(at + (uint64_t)ramp_from * stride, width, false, true, light);
	fake_line(at + (uint64_t)(ramp_from + 1) * stride, width, true, true, light);
	for (uint32_t y = 2; y < height; y++) {
		if (y != ramp_from && y != ramp_from + 1) {
			memcpy(at + (uint64_t)y * stride, at + (uint64_t)((y & 1) + (y >= ramp_from ? ramp_from : 0)) * stride, stride);
		}
	}
}

/* a session of cam_fake: darwin_session()'s, with the chart for the sensor and a timer for its frames */
static void
fake_session(void)
{
	uint32_t fps = 5, lines, gain, frame_lines, filled_lines[RING] = { 0 }, filled_gain[RING] = { 0 };

	(void)PE_parse_boot_argn("cam_fake_fps", &fps, sizeof(fps));
	fps = fps < 1 ? 1 : fps > 30 ? 30 : fps;
	darwin_frames_done = darwin_given = darwin_writes_late = 0;
	if (!ring_alloc(RAW10_STRIDE(darwin_mode->width) * darwin_mode->height)) {
		return;
	}
	lck_mtx_lock(&darwin_lock);
	for (int i = 0; i < RING; i++) {
		place[i].state = PLACE_FREE;
		place[i].sequence = 0;
	}
	lines = darwin_ask.lines;
	gain = darwin_ask.gain;
	frame_lines = darwin_ask.frame_lines;
	darwin_ask.pending = false;
	exposure_limits(&lines, &gain, &frame_lines);
	darwin_now.lines = lines;
	darwin_now.gain = gain;
	darwin_now.frame_lines = frame_lines;
	darwin_streaming = true;
	darwin_last_read = darwin_ms();
	lck_mtx_unlock(&darwin_lock);
	say("camera: the frames for Darwin: cam_fake's colour chart, %ux%u in %s's order, %u a second\n", darwin_mode->width,
	    darwin_mode->height, camera_hw->chip, fps);
	while (darwin_open && darwin_switch_to == 0) {
		int p = -1;

		wait_ms(1000 / fps);
		lck_mtx_lock(&darwin_lock);
		if (darwin_ms() - darwin_last_read > IDLE_MS) {
			lck_mtx_unlock(&darwin_lock);
			break;
		}
		if (darwin_ask.pending) {
			lines = darwin_ask.lines;
			gain = darwin_ask.gain;
			frame_lines = darwin_ask.frame_lines;
			darwin_ask.pending = false;
			exposure_limits(&lines, &gain, &frame_lines);
			darwin_now.lines = lines;
			darwin_now.gain = gain;
			darwin_now.frame_lines = frame_lines;
		}
		for (int i = 0; i < RING; i++) {
			if (place[i].state != PLACE_READING && (p < 0 || place[i].sequence < place[p].sequence)) {
				p = i;
			}
		}
		if (p >= 0) {
			place[p].state = PLACE_WRITING;
		}
		lck_mtx_unlock(&darwin_lock);
		if (p < 0) {
			darwin_writes_late++;
			continue;
		}
		if (filled_lines[p] != darwin_now.lines || filled_gain[p] != darwin_now.gain) {
			fake_fill(p, darwin_now.lines, darwin_now.gain);
			filled_lines[p] = darwin_now.lines;
			filled_gain[p] = darwin_now.gain;
		}
		lck_mtx_lock(&darwin_lock);
		place[p].state = PLACE_READY;
		place[p].sequence = ++darwin_frames_done;
		place[p].time = mach_absolute_time();
		place[p].exposure_lines = darwin_now.lines;
		place[p].gain = darwin_now.gain;
		place[p].frame_lines = darwin_now.frame_lines;
		lck_mtx_unlock(&darwin_lock);
		wakeup(&darwin_frames_done);
	}
	lck_mtx_lock(&darwin_lock);
	darwin_streaming = false;
	for (int i = 0; i < RING; i++) {
		place[i].state = PLACE_FREE;
	}
	lck_mtx_unlock(&darwin_lock);
	wakeup(&darwin_frames_done);
	ring_free();
	say("camera: the frames for Darwin stopped (%s): %llu done, %llu given\n", !darwin_open ? "closed" : darwin_switch_to != 0 ?
	    "another sensor asked for" : "nobody reads", darwin_frames_done, darwin_given);
}

static const char *
darwin_res(void)
{
	static char res[8];

	snprintf(res, sizeof(res), "res%u", darwin_mode_n);
	return res;
}

static int
camdev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	if (camera_broken) {
		return EIO;
	}
	darwin_open = true;
	return 0;
}

/* (the last close) */
static int
camdev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	darwin_open = false;
	darwin_wanted = false;
	lck_mtx_lock(&darwin_lock);
	darwin_woken = false;   /* (a wake no read took: the next opener's reads wait as they should) */
	lck_mtx_unlock(&darwin_lock);
	wakeup(DARWIN_OPEN_CHANNEL);
	return 0;
}

static int
camdev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct darwin_camera_frame f;
	uint64_t since = darwin_ms();
	int b = -1, error = 0;
	vm_offset_t at;
	uint32_t frame_bytes;

	lck_mtx_lock(&darwin_lock);
	darwin_last_read = darwin_ms();
	if (!darwin_streaming && !darwin_wanted) {
		darwin_wanted = true;
		wakeup(DARWIN_OPEN_CHANNEL);
	}
	for (;;) {
		if (camera_broken) {
			lck_mtx_unlock(&darwin_lock);
			return EIO;
		}
		b = -1;
		for (int i = 0; i < RING; i++) {
			if (place[i].state == PLACE_READY && place[i].sequence > darwin_given &&
			    (b < 0 || place[i].sequence > place[b].sequence)) {
				b = i;
			}
		}
		if (b >= 0) {
			break;
		}
		if (darwin_woken) {
			/* (its reader is being stopped, and the capture graph's stop waits for this read) */
			darwin_woken = false;
			lck_mtx_unlock(&darwin_lock);
			return EAGAIN;
		}
		if (darwin_ms() - since > (darwin_streaming ? 3000u : 15000u)) {      /* (the sensor's tables take seconds) */
			lck_mtx_unlock(&darwin_lock);
			return EAGAIN;
		}
		if (!darwin_streaming && !darwin_wanted) {
			darwin_wanted = true;      /* (the frames stopped meanwhile: another sensor) */
			wakeup(DARWIN_OPEN_CHANNEL);
		}
		struct timespec ts = { 0, 100 * NSEC_PER_MSEC };
		error = msleep(&darwin_frames_done, &darwin_lock, PZERO | PCATCH, "darwin-camera", &ts);
		if (error != 0 && error != EWOULDBLOCK) {
			lck_mtx_unlock(&darwin_lock);
			return error;
		}
		darwin_last_read = darwin_ms();
	}
	place[b].state = PLACE_READING;
	darwin_given = place[b].sequence;
	darwin_readers++;
	at = ring + (uint64_t)b * ring_place_bytes;    /* (taken while the ring cannot change) */
	frame_bytes = ring_frame_bytes;
	bzero(&f, sizeof(f));
	memcpy(f.magic, DARWIN_CAMERA_MAGIC, 8);
	f.header_bytes = sizeof(f);
	f.width = darwin_mode->width;
	f.height = darwin_mode->height;
	f.stride = RAW10_STRIDE(darwin_mode->width);
	f.format = 1;
	f.bayer = darwin_source == SOURCE_CSID_TPG ? 0 : darwin_source == SOURCE_SENSOR_PATTERN ? camera_hw->pattern_bayer
	    : camera_hw->bayer;
	f.black = 64;
	f.sequence = place[b].sequence;
	f.time = place[b].time;
	f.exposure_lines = place[b].exposure_lines;
	f.line_ns = darwin_line_ns;
	f.gain = place[b].gain;
	f.gain_unity = GAIN_UNITY;
	f.gain_max = GAIN_MAX;
	f.frame_lines = place[b].frame_lines;
	f.frame_lines_min = darwin_mode->frame_length;
	f.frame_lines_max = FRAME_LINES_MAX;
	f.margin = EXPOSURE_MARGIN;
	f.sensor = camera_hw_index;
	f.focus = camera_af_position;
	strlcpy(f.chip, camera_hw->chip, sizeof(f.chip));
	f.upside_down = darwin_board()->cameras.sensors[camera_hw_index].upside_down;
	f.darwin_back = darwin_board()->cameras.darwin_sensor;
	f.darwin_front = darwin_board()->cameras.darwin_front;
	lck_mtx_unlock(&darwin_lock);

	error = uiomove((caddr_t)&f, (int)MIN(sizeof(f), (size_t)uio_resid(uio)), uio);
	if (error == 0 && uio_resid(uio) > 0) {
		uint32_t n = (uint32_t)MIN((uint64_t)frame_bytes, (uint64_t)uio_resid(uio));

		uint64_t t0 = mach_absolute_time(), t1, t2;

		/* (what the IFE wrote went past the processor's caches) */
		darwin_cache_flush(at, at + n);
		t1 = mach_absolute_time();
		error = uiomove((caddr_t)at, (int)n, uio);
		t2 = mach_absolute_time();
		if (f.sequence <= 3 || f.sequence % 300 == 0) {
			uint64_t forgotten, copied;

			absolutetime_to_nanoseconds(t1 - t0, &forgotten);
			absolutetime_to_nanoseconds(t2 - t1, &copied);
			say("camera: frame %llu read: %u bytes, the caches' lines forgotten in %llu us, copied in %llu us\n",
			    f.sequence, n, forgotten / 1000, copied / 1000);
		}
	}
	lck_mtx_lock(&darwin_lock);
	if (place[b].state == PLACE_READING) {
		place[b].state = PLACE_READY;
	}
	darwin_last_read = darwin_ms();
	if (--darwin_readers == 0) {
		wakeup(&darwin_readers);
	}
	lck_mtx_unlock(&darwin_lock);
	return error;
}

/* one picture kept at a time: two writers at once would leave one's header over the other's pixels */
static LCK_MTX_DECLARE(keep_lock, &darwin_lck_grp);

/* DARWIN_CAMERA_KEEP: a picture for the host, in one piece of memory the loader hands over. */
static int
keep_picture(const struct darwin_camera_command *c, struct uio *uio)
{
	struct camera_header *h;
	uint64_t want = round_page(CAMERA_HEADER_BYTES + (uint64_t)c->bytes);
	int error;

	if (c->bytes == 0 || c->d < 1 || c->d > 3 || (uint64_t)c->c * c->b > (uint64_t)c->bytes * 2) {
		return EINVAL;
	}
	if (camera_keep == 0 || camera_keep_bytes < want) {
		return ENOSPC;                  /* (the piece is made when the device is, while there is memory in one piece) */
	}
	lck_mtx_lock(&keep_lock);
	h = (struct camera_header *)camera_keep;
	bzero(h, CAMERA_HEADER_BYTES);
	memcpy(h->magic, "RWCAM001", 8);
	h->width = c->a;
	h->height = c->b;
	h->stride = c->c;
	h->format = c->d;
	h->bayer = c->d == 1 ? camera_hw->bayer : 0;
	h->frame_bytes = c->bytes;
	h->source = 2;
	strlcpy(h->sensor, "Darwin", sizeof(h->sensor));
	error = uiomove((caddr_t)(camera_keep + CAMERA_HEADER_BYTES), (int)MIN((uint64_t)c->bytes, (uint64_t)uio_resid(uio)), uio);
	h->frames = error == 0 ? 1 : 0;
	darwin_cache_clean(camera_keep, camera_keep + want);
	loader_recording[0] = kvtophys(camera_keep);
	loader_recording[1] = want;
	loader_recording[2] = (uint64_t)camera_keep;
	lck_mtx_unlock(&keep_lock);
	say("camera: a picture from Darwin for the host: %ux%u, format %u, %u bytes\n", c->a, c->b, c->d, c->bytes);
	return error;
}

static int
camdev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct darwin_camera_command c;
	int error;

	if (uio_resid(uio) < (user_ssize_t)sizeof(c)) {
		return EINVAL;
	}
	if ((error = uiomove((caddr_t)&c, sizeof(c), uio)) != 0) {
		return error;           /* (the writer's memory could not be read: its own error, not "invalid") */
	}
	if (c.command == DARWIN_CAMERA_EXPOSURE) {
		lck_mtx_lock(&darwin_lock);
		darwin_ask.lines = c.a;
		darwin_ask.gain = c.b;
		darwin_ask.frame_lines = c.c;
		darwin_ask.pending = true;
		lck_mtx_unlock(&darwin_lock);
		return 0;
	}
	if (c.command == DARWIN_CAMERA_KEEP) {
		return keep_picture(&c, uio);
	}
	if (c.command == DARWIN_CAMERA_FOCUS) {
		lck_mtx_lock(&darwin_lock);
		darwin_ask.focus = c.a;
		darwin_ask.focus_pending = true;
		lck_mtx_unlock(&darwin_lock);
		return 0;
	}
	if (c.command == DARWIN_CAMERA_WAKE) {
		lck_mtx_lock(&darwin_lock);
		darwin_woken = true;
		lck_mtx_unlock(&darwin_lock);
		wakeup(&darwin_frames_done);
		return 0;
	}
	if (c.command == DARWIN_CAMERA_SENSOR) {
		if (c.a >= camera_sensor_count) {
			return EINVAL;
		}
		lck_mtx_lock(&darwin_lock);
		darwin_switch_mode = c.b;
		darwin_switch_to = c.a + 1;
		lck_mtx_unlock(&darwin_lock);
		wakeup(DARWIN_OPEN_CHANNEL);
		return 0;
	}
	return EINVAL;
}

static const struct cdevsw camdev_cdevsw = {
	.d_open = camdev_open, .d_close = camdev_close, .d_read = camdev_read, .d_write = camdev_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/*
 * The device node, made as the thread starts (before mediaserverd does: its capture stack looks for
 * cameras once, when it starts); reads wait until serve_darwin() is there to answer them.
 */
static bool camdev_made;

void
camera_dev_make(void)
{
	int major = cdevsw_add(-1, &camdev_cdevsw);

	camdev_made = major >= 0 && devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-camera") != NULL;
}

/*
 * A mode the sessions take: at most 13 megapixels and 30 frames a second (31 with what a table rounds). The
 * ring is three of its frames, wired; a mode past that, asked for by any process that opens the node, would
 * take hundreds of megabytes of the phone's memory.
 */
#define DARWIN_MOST_PIXELS      13000000ull
#define DARWIN_MOST_FPS_MILLI   31000u

static bool
darwin_mode_fits(const struct camera_tab_mode *o)
{
	return (uint64_t)o->width * o->height <= DARWIN_MOST_PIXELS && o->fps_milli <= DARWIN_MOST_FPS_MILLI;
}

/*
 * The sensor (and its mode) the sessions take: its tables, the mode asked for or else the one with
 * the most pixels of those at 4:3 that darwin_mode_fits() (the wide one's 4000x3000, the front one's
 * 2304x1728, the ultra-wide's 3264x2448, the macro's 1600x1200), the colour bars' source (cam_pattern),
 * the first exposure. False if the sensor cannot be used, or the mode asked for is past those limits.
 */
static bool
darwin_select(unsigned index, uint32_t mode_n)
{
	camera_select_sensor(index);
	if (!camera_fake) {
		camera_find_pins();
	}
	if (!camera_tab_load()) {
		return false;
	}
	if (mode_n >= camera_tab->modes) {
		uint64_t best = 0;

		mode_n = 0;
		for (uint32_t m = 0; m < camera_tab->modes; m++) {
			const struct camera_tab_mode *o = &camera_tab_modes[m];
			uint64_t pixels = (uint64_t)o->width * o->height;

			if (o->width * 3 == o->height * 4 && darwin_mode_fits(o) && pixels > best) {
				best = pixels;
				mode_n = m;
			}
		}
	}
	if (!darwin_mode_fits(&camera_tab_modes[mode_n])) {
		say("camera: mode %u (%ux%u, %u.%03u frames/s) is more than the sessions take (%llu pixels, %u.%03u frames/s at most)\n", mode_n,
		    camera_tab_modes[mode_n].width, camera_tab_modes[mode_n].height, camera_tab_modes[mode_n].fps_milli / 1000,
		    camera_tab_modes[mode_n].fps_milli % 1000,
		    DARWIN_MOST_PIXELS, DARWIN_MOST_FPS_MILLI / 1000, DARWIN_MOST_FPS_MILLI % 1000);
		return false;
	}
	darwin_mode_n = mode_n;
	darwin_mode = &camera_tab_modes[mode_n];
	if (darwin_mode->lanes < 1 || darwin_mode->lanes > (darwin_mode->cphy ? 3u : 4u) || darwin_mode->data_type != RAW10_DT ||
	    darwin_mode->width % 4 != 0 || darwin_mode->fps_milli == 0 || darwin_mode->frame_length == 0) {
		say("camera: mode %u is not what this is written for\n", mode_n);
		return false;
	}
	darwin_line_ns = (uint32_t)(1000000000000ull / ((uint64_t)darwin_mode->fps_milli * darwin_mode->frame_length));
	uint32_t pattern = 0, count = 0;
	const struct camera_tab_entry *tpgon;

	(void)PE_parse_boot_argn("cam_pattern", &pattern, sizeof(pattern));
	tpgon = camera_tab_find("tpgon", &count);
	darwin_source = pattern == 0 ? SOURCE_SENSOR : pattern == 1 && tpgon != NULL && count > 0 && tpgon[0].address != 0 ?
	    SOURCE_SENSOR_PATTERN : SOURCE_CSID_TPG;
	if (pattern != 0) {
		say("camera: cam_pattern=%u: %s\n", pattern, darwin_source == SOURCE_SENSOR_PATTERN
		    ? "the sensor's colour bars (its tpgon table)" :
		    "the CSID's colour bars");
	}
	/* the first exposure, until the program asks for its own: boot-args as cam=4's, else a room's */
	darwin_ask.lines = darwin_mode->frame_length - EXPOSURE_MARGIN;
	darwin_ask.gain = 8 * GAIN_UNITY;
	darwin_ask.frame_lines = 0;
	(void)PE_parse_boot_argn("cam_shutter", &darwin_ask.lines, sizeof(darwin_ask.lines));
	(void)PE_parse_boot_argn("cam_gain", &darwin_ask.gain, sizeof(darwin_ask.gain));
	say("camera: /dev/darwin-camera: the %s camera's frames (mode %u: %ux%u, %u.%03u frames/s at the most), whenever it is "
	    "read\n", camera_hw->name, mode_n, darwin_mode->width, darwin_mode->height, darwin_mode->fps_milli / 1000,
	    darwin_mode->fps_milli % 1000);
	return true;
}

/* cam=5: a session whenever a read wants frames, another sensor whenever one is asked for, until a fault. */
void
camera_serve_darwin(void)
{
	uint32_t mode_n = ~0u;

	if (!camdev_made) {
		say("camera: /dev/darwin-camera cannot be made\n");
		return;
	}
	/* boot-arg cam_mode=N: the sensor's mode N of its module file's table; one that cannot be used, or none: its usual one */
	(void)PE_parse_boot_argn("cam_mode", &mode_n, sizeof(mode_n));
	if (!darwin_select(camera_hw_index, mode_n) && (mode_n == ~0u || !darwin_select(camera_hw_index, ~0u))) {
		/*
		 * (a cam_mode that cannot be used: the usual mode instead.) Neither: no frames in this run, and said so
		 * to whoever opens the node -- it stays there, and was opened and read as if the camera were coming, each
		 * read waiting its 15 s for frames nothing would make, and each DARWIN_CAMERA_SENSOR taken and never done.
		 */
		camera_give_up("the sensor's tables or modes cannot be used");
		say("camera: /dev/darwin-camera: no frames in this run\n");
		return;
	}
	while (!camera_broken) {
		lck_mtx_lock(&darwin_lock);
		while (!camera_broken && !(darwin_open && darwin_wanted) && darwin_switch_to == 0) {
			(void)msleep(DARWIN_OPEN_CHANNEL, &darwin_lock, PZERO, "darwin-camera-idle", NULL);
		}
		unsigned to = darwin_switch_to;

		darwin_switch_to = 0;
		lck_mtx_unlock(&darwin_lock);
		if (camera_broken) {
			break;
		}
		if (to != 0) {
			/* (the last session is over: everything is down) */
			unsigned was_sensor = camera_hw_index;
			uint32_t was_mode = darwin_mode_n;

			if (!darwin_select(to - 1, darwin_switch_mode)) {
				/*
				 * A sensor or a mode that cannot be used, asked for by any process that opens the node: the one before
				 * is taken again, rather than the camera given up for the rest of the run.
				 */
				say("camera: sensor %u, mode %u cannot be used: back to sensor %u, mode %u\n", to - 1,
				    darwin_switch_mode, was_sensor, was_mode);
				if (!darwin_select(was_sensor, was_mode)) {
					camera_give_up("neither the sensor asked for nor the one before can be used");
					break;
				}
			}
			continue;
		}
		lck_mtx_lock(&darwin_lock);
		darwin_wanted = false;
		lck_mtx_unlock(&darwin_lock);
		if (camera_fake) {
			fake_session();
		} else if (!darwin_session()) {
			/*
			 * It did not start, with no fault, and everything is down again: back to the sensor and mode that
			 * last started, if that was another. Else (the first session, or that one itself) given up as before.
			 */
			unsigned was_sensor = camera_hw_index;
			uint32_t was_mode = darwin_mode_n;

			if (darwin_started && (darwin_started_sensor != was_sensor || darwin_started_mode != was_mode)) {
				say("camera: sensor %u, mode %u did not start: back to sensor %u, mode %u\n", was_sensor, was_mode,
				    darwin_started_sensor, darwin_started_mode);
				if (darwin_select(darwin_started_sensor, darwin_started_mode)) {
					continue;
				}
			}
			camera_give_up("the camera did not start");
			break;
		}
	}
	say("camera: /dev/darwin-camera: no more frames in this run\n");
}
