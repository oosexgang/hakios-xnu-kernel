/*
 * What the parts of the modem's driver share. board/mpss.c starts the modem and keeps its link; what the modem asks of us over
 * that link, each a service of its own on the router (board/qrtr_router.h), is a file of its own:
 *
 *   board/rmtfs.c         its file systems, which are partitions of the phone's storage
 *   board/tqftp.c         its files of configuration, over TFTP
 *   board/servreg.c       where its services are, for its own domains to find them
 *   board/ipa_qmi.c       what is where in the memory of the IPA, which moves packets between it and us
 *
 * And before the modem starts, board/ipa_firmware.c: the IPA's clock, its view of the memory, its firmware and its registers.
 *
 * Every one of those services is called from the link's one thread, but for its start and its stop. What we ask of the modem's own services:
 *
 *   board/cellular.c      all of it: what calls the others, and whether a network has the phone (board/nas.c)
 *   board/dms.c           its mode: put online
 *   board/uim.c           the SIM: the slot it is in, its application, and the network chosen for it
 *   board/wds.c           the data session: its port, its format, its address
 *   board/gnss.c          its satellite receiver, for the GPS daemon
 */
#ifndef DARWIN_MPSS_H
#define DARWIN_MPSS_H

#include <stdarg.h>
#include <mach/mach_types.h>
#include <sys/types.h>
#include <sys/cdefs.h>
#include "qrtr_router.h"
#include "firmware.h"

/* A line of the driver's to the logs it goes to now (both; the kernel's own alone on an ordinary start). */
extern int darwin_mpss_say(const char *format, ...) __printflike(1, 2);
/* ... and one to both at any time: the few that say how it went. */
extern int darwin_mpss_tell(const char *format, ...) __printflike(1, 2);

/* A file of /fw, whole, in memory of *size bytes that the caller gives back (kfree_data()); NULL: not there, or not read. */
extern uint8_t *darwin_mpss_file(const char *name, uint64_t *size);

/*
 * A call to TrustZone (board/scm.h), said in the log before and after: `what' is asked, as in "to take the buffer back". The fourth
 * argument is a value, or where the rest of them lie when there are more than four. Its status; 0: done, and *answer says what.
 */
extern int32_t darwin_mpss_trustzone(const char *what, uint64_t function, uint64_t arguments, uint64_t first, uint64_t second,
    uint64_t third, uint64_t fourth, uint64_t *answer);

/*
 * Each service: offered on ROUTER (false: no port was free for it), and over, with every port it had closed and its memory given back.
 * Over is not said from the link's thread.
 */
extern bool darwin_rmtfs_start(struct darwin_qrtr_router *router);
extern void darwin_rmtfs_stop(void);
extern bool darwin_tqftp_start(struct darwin_qrtr_router *router);
extern void darwin_tqftp_stop(void);
extern bool darwin_servreg_start(struct darwin_qrtr_router *router);
extern void darwin_servreg_stop(void);
/* (memory_at: where the IPA's local memory begins in its shared memory, as its register says) */
extern bool darwin_ipa_qmi_start(struct darwin_qrtr_router *router, uint32_t memory_at);
extern void darwin_ipa_qmi_stop(void);

/*
 * The IPA made ready for the modem before that starts: clocked, shown the memory, its firmware started, and this processor's way through it
 * set up. False: it is off, as it was. Then over, after the modem is (LEAVING: on the way back to the loader, where no lock is taken); how
 * it is, for the log; and where its local memory begins in its shared memory, which darwin_ipa_qmi_start() wants.
 */
extern bool darwin_ipa_firmware_load(void);
extern void darwin_ipa_firmware_stop(bool leaving);
extern void darwin_ipa_firmware_tell(const char *when);
extern uint32_t darwin_ipa_memory_at(void);

/*
 * The modem's partitions read into memory, before the service is offered: how many of the four. And the buffer it reads and writes them
 * through: the modem let into it before it starts, and out of it again when it is shut down; false: TrustZone has not done it.
 */
extern unsigned darwin_rmtfs_load(void);
extern bool darwin_rmtfs_share(bool in);

/* The registry's table read from /fw/image, before the service is offered. */
extern void darwin_servreg_load(void);

/*
 * The phone on its network: the modem's services looked up as they come, the modem put online, the registration waited for, and then the
 * data session, which lasts if it is to be kept. It takes as long as the network does, two minutes at most; false: the modem's network
 * service never came. Then darwin_cellular_watch() goes on asking on a thread of its own, until it is all over with darwin_cellular_stop().
 */
extern bool darwin_cellular_start(struct darwin_qrtr_router *router, bool keep);
extern void darwin_cellular_watch(void);
extern void darwin_cellular_stop(void);
/* How it is, in a line for the log: into `size' bytes at `to' (100 are enough). */
extern const char *darwin_cellular_words(char *to, size_t size);

/*
 * The modem's mode: the service looked up (false: no port), whether it is there, and the modem asked to go online, which waits for its
 * answers, ten seconds and more if it does not give them; true: it agrees. Not from the link's thread.
 */
extern bool darwin_dms_start(struct darwin_qrtr_router *router);
extern void darwin_dms_stop(void);
extern bool darwin_dms_there(void);
extern bool darwin_dms_online(void);

/*
 * The SIM: its services looked up (false: no port), and over. darwin_uim_advance(), called about every second until the network has the
 * phone, does what the answers call for; `online': the modem has agreed to be.
 */
extern bool darwin_uim_start(struct darwin_qrtr_router *router);
extern void darwin_uim_stop(void);
extern void darwin_uim_advance(bool online);

/*
 * The data session: its services looked up (false: no port), and over, which takes en1 down. It is brought up by the modem's answers, by
 * the network's having the phone or not, and by the time: darwin_wds_advance() is called every second or two.
 */
extern bool darwin_wds_start(struct darwin_qrtr_router *router);
extern void darwin_wds_stop(void);
extern void darwin_wds_registered(bool registered);
extern void darwin_wds_advance(void);
extern bool darwin_wds_up(void);

/*
 * The satellite receiver: its service looked up (false: no port), and over. What the programs want of it goes to the modem from
 * darwin_gnss_advance(), which the modem's thread calls every two seconds, and at once when darwin_gnss_hurry() says so (once for each time).
 */
extern bool darwin_gnss_start(struct darwin_qrtr_router *router);
extern void darwin_gnss_stop(void);
extern void darwin_gnss_advance(void);
extern bool darwin_gnss_hurry(void);

/* What has been asked for since the kernel started, for the log. */
struct darwin_rmtfs_counts {
	uint32_t requests, reads, writes, sectors_read, sectors_written, refused;
};
extern struct darwin_rmtfs_counts darwin_rmtfs_counts(void);
struct darwin_tqftp_counts {
	uint32_t requests, served, refused;
};
extern struct darwin_tqftp_counts darwin_tqftp_counts(void);
extern uint32_t darwin_servreg_questions(void);

#endif /* DARWIN_MPSS_H */
