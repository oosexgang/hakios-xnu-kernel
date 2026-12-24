/*
 * Darwin arch/um: the Bluetooth controller of the phone the kernel runs on, which Android drives, and what the kernel
 * and the controller's host say to each other.
 *
 * Darwin's bluetoothd talks HCI to a controller through what bsd/dev/board/bt_host.c makes (the service "bluetooth",
 * the kernel control com.apple.uart.sk.bluetooth, a Skywalk pipe), in H4 packets. On a phone of its own the controller
 * is on a UART of the SoC and the kernel boots it (bsd/dev/board/bt_wcn6750.c); here it is Android's, behind its
 * Bluetooth HAL -- the vendor's, which loads the controller's firmware and keeps its transport --, which darwin-btd
 * (gsi/daemons/btd, Java under app_process) drives. The kernel (bsd/dev/um/um_bt.c) is bt_host.c's controller.
 *
 * One SOCK_SEQPACKET socket pair. A message is one whole H4 packet -- its type (1 command, 2 ACL, 3 SCO, 4 event,
 * 5 ISO), then the packet as the HAL takes and gives it --, or one of these, by its first byte:
 *
 *   darwin-btd -> kernel   UMB_HELLO   [0xf1, status, hal]: the HAL initialised (status 0) or not (1 no HAL, 2 the
 *                                      HAL refused or did not answer); hal: HIDL major * 10 + minor (10: 1.0),
 *                                      AIDL 100 + its version, 0 none
 *
 * Packets go either way only after a HELLO of status 0. darwin-btd closes the HAL when the kernel's end goes.
 */
#ifndef _UM_UM_BT_H_
#define _UM_UM_BT_H_

#define UMB_BTD_FD              3                       /* (darwin-btd's) its end of the socket */
#define UMB_HELLO               0xf1
#define UMB_PACKET_MOST         (1 + 4 + 0x3fff)        /* the longest message: an ISO packet with its type */

enum {
	UMB_OK          = 0,
	UMB_NO_HAL      = 1,
	UMB_HAL_FAILED  = 2,
};

#endif /* _UM_UM_BT_H_ */
