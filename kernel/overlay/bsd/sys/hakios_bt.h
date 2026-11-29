/*
 * Bluetooth: a controller's driver (bsd/dev/hakios_bt.c, a WCN6750 on a UART of the SoC) hands its controller to the
 * side Darwin talks to (bsd/dev/hakios_bt_host.c), which makes what bluetoothd opens -- the IORegistry service
 * "bluetooth" (iokit/Kernel/HakiosBluetooth.cpp), /dev/btwake and its fellows, a Skywalk pipe and the kernel control
 * com.apple.uart.sk.bluetooth -- and carries H4 packets between the two.
 */
#ifndef _SYS_HAKIOS_BT_H
#define _SYS_HAKIOS_BT_H

#include <stdint.h>

struct hakios_bt_controller {
	const char *name;
	/* one whole H4 packet to the controller: 0, or an errno */
	int (*send)(const uint8_t *h4, unsigned length);
	/*
	 * one whole H4 packet from it, waiting WAIT_MS at most for its first byte: its length; 0 when none came (or the
	 * wait was cut short by kick); < 0 when what came was not one, and was thrown away
	 */
	int (*receive)(uint8_t *h4, unsigned room, unsigned wait_ms);
	/* a receive that waits is to come back at once: bluetoothd has written something */
	void (*kick)(void);
};

/* The Darwin side made, and a thread carrying packets for good: 0, or an errno (nothing is made then) */
int hakios_bt_start(const struct hakios_bt_controller *controller);

/* The service bluetoothd finds the controller by (iokit/Kernel/HakiosBluetooth.cpp): 0, or an errno; and taken away */
int hakios_bt_publish(void);
void hakios_bt_unpublish(void);

/* boot-arg bt=N: the phone's Bluetooth (bsd/dev/hakios_bt.c); and at the run's end, the controller powered down */
void hakios_bt_init(void);
void hakios_bt_quiesce(void);

#endif /* _SYS_HAKIOS_BT_H */
