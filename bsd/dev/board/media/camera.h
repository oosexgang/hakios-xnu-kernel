/*
 * What the files of the camera's driver share (camera.c says what it does, and the limits it keeps to): the sensor being worked on, the
 * log, and each file's part that the others use.
 */
#ifndef DARWIN_CAMERA_H
#define DARWIN_CAMERA_H

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <miscfs/devfs/devfs.h>
#include <sys/board/loader.h>
#include <sys/board/drivers.h>
#include <sys/board/audio.h>
#include <sys/board/uapi/camera.h>

#include "firmware.h"
#include "kernel.h"
#include "smmu_space.h"
#include "soc.h"
#include "camera_regs.h"
#include "cache.h"
#include "board.h"
#include "log.h"

extern uint32_t camera_level;           /* boot-arg cam: how far to go (camera.c's first page) */
extern bool camera_broken;              /* something did not do as it should have: nothing more is written in this run */
extern bool camera_leaving;             /* the run is ending, or panicking: no lock is taken and nothing sleeps */

DARWIN_DEFINE_SAY(!camera_leaving && ml_get_interrupts_enabled())

#include "mmio.h"
#include "time.h"

#define wait_ms(ms)             darwin_wait_ms((ms), camera_leaving)   /* (spun on the way out) */

/* says why, once, and from then on only what switches off is written */
void camera_give_up(const char *why);

/* a pin's two registers, and the four things done with them */
extern vm_offset_t camera_tlmm;
#define DARWIN_TLMM             camera_tlmm
#include "tlmm.h"

/* ---- camera_power.c ---- */

#include "i2c_gpio.h"
#include "spmi.h"

#define TLMM_PHYS               (darwin_board()->pins.tlmm)     /* the SoC file's pins { } */
#define PM8008_LDOS             7       /* LDO1 to LDO7: another number is refused before anything is read or written */

/* how a sensor takes its exposure: its chip's way */
enum {
	CAMERA_REGS_OV_PAGED,           /* OmniVision, 8-bit registers in pages (0xfd): exposure 0x0e/0x0f, gain 0x22, VTS 0x14/0x15 */
	CAMERA_REGS_SMIA,               /* SMIA: frame length 0x0340, coarse integration 0x0202, analog gain 0x0204, hold 0x0104 */
	CAMERA_REGS_OV16,               /* OmniVision, 16-bit addresses: exposure 0x3500.., gain 0x3508, VTS 0x380e, hold 0x3208 */
};

/* a sensor as the driver works on it: the board's wiring, its chip's ways, its clocks' registers */
struct camera_sensor_hw {
	char            name[40];       /* "macro (OV02B10)" */
	const char *    tab;
	char            bus_name[24];   /* "CCI 1 master 0" */
	unsigned        sda, scl, reset;
	uint32_t        mclk_cmd, mclk_cbcr;
	unsigned        mclk_pin;
	struct darwin_camera_supply vana, vdig, vio;
	unsigned        csiphy;
	uint32_t        phy_cbcr, timer_cmd, timer_cbcr;
	uint8_t         regs, bayer, pattern_bayer;
	bool            exposure, focus_motor;
	const char *    chip;           /* for the frames' header */
	uint16_t        gain_unity, gain_max;
};

extern struct camera_sensor_hw camera_sensors[4];
extern unsigned camera_sensor_count, camera_hw_index;
extern const struct camera_sensor_hw *camera_hw;        /* the one being worked on: camera_sensors[camera_hw_index] */
/* the board's sensors, each with its chip's ways; false (and said why) when one of them cannot be worked with */
bool camera_sensors_from_board(void);

/* The pins written while powered up, as they were found, to be put back at the power-down. */
extern uint32_t camera_found_reset_cfg, camera_found_reset_io, camera_found_mclk_cfg;
extern bool camera_pins_found;
void camera_find_pins(void);
void camera_reset_pin(bool high);
void camera_show_pin(unsigned pin, const char *what);

struct camera_bus {
	const char *    name;
	struct i2c_gpio pins;
};
extern struct camera_bus camera_pmic_bus;       /* the PM8008i's */
extern struct camera_bus camera_cci_bus;        /* the sensor's */
/* `out' written, then for a read `in_count' bytes after a repeated start; false if anybody did not acknowledge */
bool camera_i2c(struct camera_bus *b, uint8_t address, const uint8_t *out, unsigned out_count, uint8_t *in, unsigned in_count);

/* the PMIC's GPIO that holds the PM8008i in reset */
extern struct darwin_spmi camera_spmi;
extern bool camera_pgpio_found, camera_pgpio_changed;
extern const uint8_t camera_pgpio_which[5];             /* its registers that are put back ... */
extern uint8_t camera_pgpio_found_regs[5];              /* ... to these */
void camera_pgpio_find(void);
const char *camera_pgpio_read(uint8_t reg, uint8_t *value);
bool camera_pgpio_read_all(uint8_t *regs);
bool camera_pgpio_put(uint8_t reg, uint8_t value, bool force);
bool camera_pgpio_active(uint8_t *regs);

/* the PM8008i; `force': written although the camera has been given up (it switches something off) */
extern uint64_t camera_pm8008_retries;
extern bool camera_ldo_switched[PM8008_LDOS + 1];       /* (by the LDO's number: [0] is not used) */
bool camera_pm8008_get(uint8_t address, uint16_t reg, uint8_t *values, unsigned count);
bool camera_pm8008_put(uint8_t address, uint16_t reg, uint8_t value, bool force);
bool camera_ldo_on(unsigned n, unsigned mv);
void camera_ldo_off(unsigned n);
void camera_show_ldo(unsigned n);

/* ---- camera_clock.c ---- */

extern vm_offset_t camera_gcc, camera_camcc;            /* the two clock controllers, mapped */
/* switched on by this driver, and so to be switched off by it: the camera subsystem's power, the sensor's clock, the rails' votes */
extern bool camera_gdsc_switched, camera_mclk_switched, camera_rails_voted;

bool camera_gdsc_on(void);
void camera_gdsc_off(void);
bool camera_mclk_on(uint32_t khz);      /* 19200, the crystal's, or 24000, of PLL2 */
void camera_mclk_off(void);
bool camera_rails(bool on);             /* CX and MX, asked of RPMh */
bool camera_pll0_up(void);
void camera_pll0_down(void);
bool camera_clocks_up(void);            /* what CSID-lite, IFE-lite and the CSIPHY run on */
void camera_clocks_down(void);
/* nothing is written by these two: they say how it all is */
void camera_show_clocks(void);
void camera_look_around(void);

/* ---- camera_capture.c ---- */

#define CAMERA_FRAME_ADDRESSES  0x40000000ull   /* the IFE's addresses for the frames (in dt's iova pool 0x100000-0xfff00000) */
#define CAMERA_HEADER_BYTES     4096
#define CAMERA_FRAMES           2

/* What the loader hands to the host (userland/components/camera/tools/camraw.py reads it), before the frames themselves. */
struct camera_header {
	char            magic[8];       /* "RWCAM001" */
	uint32_t        width, height;  /* pixels */
	uint32_t        stride;         /* bytes from one line to the next */
	uint32_t        format;         /* 1: MIPI RAW10, packed (four pixels in five bytes) */
	uint32_t        bayer;          /* 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR */
	uint32_t        frames;         /* how many were written whole */
	uint32_t        frame_bytes;    /* each, from CAMERA_HEADER_BYTES on */
	uint32_t        source;         /* 0: the CSID's test pattern, 1: the sensor */
	char            sensor[16];
	uint32_t        last;           /* which of the frames' places holds the last one written */
};

extern vm_offset_t camera_frames;               /* the memory the IFE writes: a camera_header, then CAMERA_FRAMES places */
extern uint64_t camera_frames_bytes;
extern vm_offset_t camera_keep;                 /* memory in one piece, taken at boot */
extern uint64_t camera_keep_bytes;
bool camera_frames_alloc(uint32_t width, uint32_t height, uint32_t stride, uint32_t source);
bool camera_smmu_up(void);
bool camera_smmu_faults(void);                  /* true: none */

extern vm_offset_t camera_csid, camera_ife, camera_csiphy;      /* the three blocks, mapped */
extern bool camera_csid_running, camera_ife_running;            /* ... and which of them is to be stopped */
/* A block's register written (for `check', read back), unless the camera has been given up. */
bool camera_put(vm_offset_t base, const char *what, uint32_t offset, uint32_t value, bool check);
/* the camera subsystem: rails, power, clocks, SMMU; and all of it off again in the reverse order */
bool camera_titan_up(void);
void camera_titan_down(void);
bool camera_csid_reset(void);
bool camera_csid_config(int phy, unsigned lanes, uint32_t lane_cfg, uint32_t vc, uint32_t width, uint32_t height, bool cphy);
bool camera_tpg_start(void);                    /* the CSID's own test pattern instead of a sensor's lanes */
bool camera_ife_config(uint64_t address, uint32_t frame_bytes, uint32_t frame_inc);
void camera_show_paths(const char *when);
void camera_capture_tpg(void);                  /* cam=3 */

/* ---- camera_sensor.c ---- */

/*
 * The sensor's tables are Android's, read at run time from fw/ of the small image, where
 * userland/build.sh puts what userland/components/camera/tools/camsensor.py makes of the sensor's module file ("RWCTAB02"):
 * the slave address and the chip ID's read, the lane assignment, the modes, the power sequences
 * (Android's cam_sensor kinds: 0 MCLK, 1 VANA, 2 VDIG, 3 VIO, 8 RESET, with their delays) and the
 * register tables (init, res0.., on, off, ...).
 */
struct camera_tab_head {
	char            magic[8];       /* "RWCTAB02" */
	uint32_t        slave, address_bytes, data_bytes, id_address, id, id_mask, lane_assign, modes;
};
struct camera_tab_mode {
	uint32_t        width, height, x, y, lanes, cphy, settle, pixel_clock, line_length, frame_length, fps_milli, data_type;
};
struct camera_tab_entry {
	uint16_t        address, data;  /* (a power sequence's: kind, value -- MCLK in kHz) */
	uint8_t         address_bytes, data_bytes, operation, zero;
	uint32_t        delay_us;
};

extern const struct camera_tab_head *camera_tab;        /* the sensor's tables, once camera_tab_load() has found them */
extern const struct camera_tab_mode *camera_tab_modes;
extern uint32_t camera_af_position;                     /* where the lens is: DARWIN_CAMERA_NO_FOCUS while the motor is off */

void camera_select_sensor(unsigned i);                  /* camera_sensors[i] from now on: its bus, its pins */
bool camera_tab_load(void);
const struct camera_tab_entry *camera_tab_find(const char *name, uint32_t *count);
uint8_t camera_sensor_address(void);
void camera_sensor_delay(uint32_t us);
/* as the tables' power sequences say; what was found switched on is left so */
bool camera_power_up(void);
void camera_power_down(void);
bool camera_healthy(void);                              /* its LDOs ready and none over its current */
bool camera_read_chip_id(void);                         /* true: the chip the tables are for */
bool camera_sensor_table(const char *name);             /* one of its tables written in order */
bool camera_sensor_write(uint16_t address, uint16_t value, bool sixteen);
bool camera_exposure(const struct camera_tab_mode *mode);       /* cam_shutter, cam_gain, cam_vblank, or what cam=5 asks */
void camera_af_up(bool sensor_frames);
void camera_af_move(uint32_t position);
void camera_af_down(void);

/* ---- camera_csiphy.c ---- */

/* `lanes' lanes (trios) of the module file's lane assignment, at a rate a C-PHY needs to know */
bool camera_csiphy_up(unsigned lanes, bool cphy, uint32_t lane_assign, unsigned settle, uint64_t bits_per_lane);
void camera_csiphy_down(void);
void camera_show_csiphy(const char *when);

/* ---- camera_darwin.c ---- */

extern bool camera_fake;                /* cam_fake=1: a chart drawn here instead of a sensor's frames */

void camera_dev_make(void);             /* /dev/darwin-camera */
void camera_serve_darwin(void);         /* the camera's thread, for as long as the run lasts */

#endif /* DARWIN_CAMERA_H */
