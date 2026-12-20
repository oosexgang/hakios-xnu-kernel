/*
 * What the parts of the modem's driver share. board/mpss.c starts the modem and keeps its link; what the modem asks of us over
 * that link, each a service of its own on the router (board/qrtr_router.h), is a file of its own:
 *
 *   board/tqftp.c         its files of configuration, over TFTP
 *
 * Every one of them is called from the link's one thread, but for its start and its stop.
 */
#ifndef DARWIN_MPSS_H
#define DARWIN_MPSS_H

#include <stdarg.h>
#include <mach/mach_types.h>
#include <sys/types.h>
#include <sys/cdefs.h>

/* A line of the driver's to the logs it goes to now (both; the kernel's own alone on an ordinary start). */
extern int darwin_mpss_say(const char *format, ...) __printflike(1, 2);

/* A file of /fw, whole, in memory of *size bytes that the caller gives back (kfree_data()); NULL: not there, or not read. */
extern uint8_t *darwin_mpss_file(const char *name, uint64_t *size);

#endif /* DARWIN_MPSS_H */
