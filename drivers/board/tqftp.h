/*
 * The modem's files of configuration, served to it over TFTP in the IPC router's datagrams (Linux's tqftpserv): board/tqftp.c.
 */
#ifndef DARWIN_TQFTP_H
#define DARWIN_TQFTP_H

#include "qrtr_router.h"

/* The service, offered on ROUTER. False: no port was free for it. */
extern bool darwin_tqftp_start(struct darwin_qrtr_router *router);
/* ... and over: every transfer ended, its port closed and its memory given back. Not from the link's thread. */
extern void darwin_tqftp_stop(void);

/* What has been asked for since the kernel started. */
struct darwin_tqftp_counts {
	uint32_t requests, served, refused;
};
extern struct darwin_tqftp_counts darwin_tqftp_counts(void);

#endif /* DARWIN_TQFTP_H */
