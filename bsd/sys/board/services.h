/*
 * The IOKit services Darwin's programs wait for, made in iokit/Kernel when a driver says that what stands behind them is there.
 */
#ifndef _SYS_BOARD_SERVICES_H_
#define _SYS_BOARD_SERVICES_H_

#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS
/* "bluetooth", by which bluetoothd finds a controller (BoardBluetooth.cpp): 0, or an errno; and taken away, for one with nothing behind it. */
int board_bt_publish(void);
void board_bt_unpublish(void);

/* AHSFirmwareReadyNotifier, which iOS's haptic server starts for (BoardHaptics.cpp): the motor plays; it is given up on. */
void DarwinHapticsReady(void);
void DarwinHapticsGone(void);

/* The radio behind an interface and its address, 6 bytes, as configd and wifid look for them (BoardWLAN.cpp): once, when it is there. */
void DarwinWLANStart(const char *interface, const uint8_t *address);

/* The cellular interface (en1) and baseband service nubs, published when modem/cell is up (BoardBaseband.cpp). */
void DarwinCellularStart(const char *interface, const uint8_t *address);

/*
 * An IOMedia of that name (BoardMedia.cpp), where Darwin's programs look for their disk: "disk0" of BYTES, whose device node is
 * MAJOR, MINOR. 0, or an errno.
 */
int darwin_media_publish(const char *bsd_name, uint64_t bytes, uint32_t block_size, int major, int minor);

/*
 * How many surfaces there are and how much wired memory they hold (MiniIOSurface.cpp), for the kernel's report of its memory; and of those
 * marked volatile, whose makers say the pixels may go, how many there are and how many of them nobody has used for a while.
 */
void MiniIOSurfaceUsage(uint32_t *count, uint64_t *bytes);
void MiniIOSurfaceVolatile(uint32_t *idle, uint64_t *idle_bytes, uint32_t *marked, uint64_t *marked_bytes);
__END_DECLS

#endif /* _SYS_BOARD_SERVICES_H_ */
