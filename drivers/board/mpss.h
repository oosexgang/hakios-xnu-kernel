/*
 * What the parts of the modem's driver share. board/mpss.c starts the modem and keeps its link; what the modem asks of us over
 * that link, each a service of its own on the router (board/qrtr_router.h), is a file of its own:
 *
 *   board/tqftp.c         its files of configuration, over TFTP
 *   board/servreg.c       where its services are, for its own domains to find them
 *   board/ipa_qmi.c       what is where in the memory of the IPA, which moves packets between it and us
 *
 * Every one of them is called from the link's one thread, but for its start and its stop.
 */
#ifndef DARWIN_MPSS_H
#define DARWIN_MPSS_H

#include <stdarg.h>
#include <mach/mach_types.h>
#include <sys/types.h>
#include <sys/cdefs.h>
#include "qrtr_router.h"

/* A line of the driver's to the logs it goes to now (both; the kernel's own alone on an ordinary start). */
extern int darwin_mpss_say(const char *format, ...) __printflike(1, 2);
/* ... and one to both at any time: the few that say how it went. */
extern int darwin_mpss_tell(const char *format, ...) __printflike(1, 2);

/* A file of /fw, whole, in memory of *size bytes that the caller gives back (kfree_data()); NULL: not there, or not read. */
extern uint8_t *darwin_mpss_file(const char *name, uint64_t *size);

/*
 * Each service: offered on ROUTER (false: no port was free for it), and over, with every port it had closed and its memory given back.
 * Over is not said from the link's thread.
 */
extern bool darwin_tqftp_start(struct darwin_qrtr_router *router);
extern void darwin_tqftp_stop(void);
extern bool darwin_servreg_start(struct darwin_qrtr_router *router);
extern void darwin_servreg_stop(void);
/* (memory_at: where the IPA's local memory begins in its shared memory, as its register says) */
extern bool darwin_ipa_qmi_start(struct darwin_qrtr_router *router, uint32_t memory_at);
extern void darwin_ipa_qmi_stop(void);

/* The registry's table read from /fw/image, before the service is offered. */
extern void darwin_servreg_load(void);

/* What has been asked for since the kernel started, for the log. */
struct darwin_tqftp_counts {
	uint32_t requests, served, refused;
};
extern struct darwin_tqftp_counts darwin_tqftp_counts(void);
extern uint32_t darwin_servreg_questions(void);

#endif /* DARWIN_MPSS_H */
