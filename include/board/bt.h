/*
 * Bluetooth: a controller's driver (board/bt_uart.c, board/bt_wcn6750.c: a controller on a UART of the SoC) hands it to the
 * side Darwin talks to (bsd/dev/board/bt_host.c), which makes what bluetoothd opens -- the IORegistry service
 * "bluetooth" (iokit/Kernel/BoardBluetooth.cpp), /dev/btwake and its fellows, a Skywalk pipe and the kernel control
 * com.apple.uart.sk.bluetooth -- and carries H4 packets between the two.
 */
#ifndef _SYS_BOARD_BT_H
#define _SYS_BOARD_BT_H

#include <stdint.h>

struct board_bt_controller {
	const char *name;
	/* one whole H4 packet to the controller: 0, or an errno */
	int (*send)(const uint8_t *h4, unsigned length);
	/*
	 * one whole H4 packet from it, waiting WAIT_MS at most for its first byte: its length; 0 when none came (or the
	 * wait was cut short by kick); < 0 when what came was not one, and was thrown away (or when it failed)
	 */
	int (*receive)(uint8_t *h4, unsigned room, unsigned wait_ms);
	/* a receive that waits is to come back at once: bluetoothd has written something (NULL: receive is a poll) */
	void (*kick)(void);
};

/* The Darwin side made, and a thread carrying packets for good: 0, or an errno (nothing is made then) */
int board_bt_start(const struct board_bt_controller *controller);

/* kern.hakios.bt_state: 0 none, 1 coming up, 2 Darwin's, 3 identified only, -1 failed */
void board_bt_set_state(int state);

/* The service bluetoothd finds the controller by (iokit/Kernel/BoardBluetooth.cpp): 0, or an errno; and taken away */
int board_bt_publish(void);
void board_bt_unpublish(void);

/* boot-arg bt=N: a WCN6750 wired as the board's feature "bluetooth-wcn6750" says (board/bt_wcn6750.c); and at the run's
 * end, the controller powered down */
void hakios_bt_wcn6750_init(void);
void hakios_bt_wcn6750_quiesce(void);

/* boot-arg bt=N: WCN7850 Bluetooth on SM8650 (board/bt_wcn7850.c) */
void hakios_bt_wcn7850_init(void);
void hakios_bt_wcn7850_quiesce(void);

#endif /* _SYS_BOARD_BT_H */
