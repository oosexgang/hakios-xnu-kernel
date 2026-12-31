/*
 * HackiOS Dead-XPC / FairPlay MIG Fast-Fail Helpers
 * Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
 *
 * Pure-C helpers matching MIG reply header geometry for services that do not
 * exist on hardware without Apple SEP/FairPlay co-processors so callers
 * receive a deterministic MIG/XPC error immediately instead of stalling.
 */
#ifndef HACKIOS_FP_DEAD_XPC_H
#define HACKIOS_FP_DEAD_XPC_H

#include <mach/mach.h>
#include <mach/ndr.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Natural layout is 24 + 8 + 4 = 36 bytes without padding; avoid packed unaligned access on ARM64e. */
typedef struct {
	mach_msg_header_t Head;
	NDR_record_t      NDR;
	kern_return_t     RetCode;
} hk_mig_reply_error_t;

_Static_assert(sizeof(hk_mig_reply_error_t) == 36, "unexpected MIG reply size");

static inline bool
hk_fp_build_mig_error_reply(const mach_msg_header_t *req,
    hk_mig_reply_error_t *rep, kern_return_t rc)
{
	if (req == NULL || rep == NULL) return false;
	memset(rep, 0, sizeof(*rep));
	rep->Head.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(req->msgh_bits), 0);
	rep->Head.msgh_size = (mach_msg_size_t)sizeof(*rep);
	rep->Head.msgh_remote_port = req->msgh_remote_port;
	rep->Head.msgh_local_port = MACH_PORT_NULL;
	rep->Head.msgh_id = req->msgh_id + 100;
	rep->NDR = NDR_record;
	rep->RetCode = rc;
	return true;
}

static inline bool
hk_fp_mig_id_in_range(mach_msg_id_t msgh_id)
{
	return msgh_id >= 0 && msgh_id < 10000000;
}

#ifdef __cplusplus
}
#endif

#endif /* HACKIOS_FP_DEAD_XPC_H */
