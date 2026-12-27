/*
 * Darwin GSI: the Bluetooth controller of the phone the kernel runs on, which Android drives, and what the kernel
 * and the controller's host say to each other.
 *
 * Darwin's bluetoothd talks HCI to a controller through what bsd/dev/board/bt_host.c makes (the service "bluetooth",
 * the kernel control com.apple.uart.sk.bluetooth, a Skywalk pipe), in H4 packets. On a phone of its own the controller
 * is on a UART of the SoC and the kernel boots it (bsd/dev/board/bt_wcn6750.c); here it is Android's, behind its
 * Bluetooth HAL -- the vendor's, which loads the controller's firmware and keeps its transport --, which darwin-btd
 * (gsi/daemons/btd, Java under app_process) drives. The kernel (bsd/dev/gsi/gsi_bt.c) is bt_host.c's controller.
 *
 * One SOCK_SEQPACKET socket pair. A message is one whole H4 packet -- its type (1 command, 2 ACL, 3 SCO, 4 event,
 * 5 ISO), then the packet as the HAL takes and gives it --, or one of these, by its first byte:
 *
 *   darwin-btd -> kernel   GSI_BT_HELLO [0xf1, status, hal]: the HAL initialised (status 0) or not (1 no HAL, 2 the
 *                                      HAL refused or did not answer); hal: HIDL major * 10 + minor (10: 1.0),
 *                                      AIDL 100 + its version, 0 none
 *
 * Packets go either way only after a HELLO of status 0. darwin-btd closes the HAL when the kernel's end goes.
 */
#ifndef _GSI_BT_H_
#define _GSI_BT_H_

#define GSI_BT_BTD_FD           3                       /* (darwin-btd's) its end of the socket */
#define GSI_BT_HELLO            0xf1
#define GSI_BT_PACKET_MOST      (1 + 4 + 0x3fff)        /* the longest message: an ISO packet with its type */

enum {
	GSI_BT_OK       = 0,
	GSI_BT_NO_HAL   = 1,
	GSI_BT_HAL_FAILED = 2,
};

#endif /* _GSI_BT_H_ */
