/* SPDX-License-Identifier: MIT */
#ifndef MTLB_LLVM35_UPGRADE_H
#define MTLB_LLVM35_UPGRADE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Check if `data[0..len]` is an MTLB library whose embedded bitcode uses legacy
 * LLVM 3.5 records (METADATA_STRING_OLD / METADATA_OLD_NODE / INBOUNDS_GEP_OLD /
 * implicit-type LOAD or CALL). If so, produces a newly malloc'd upgraded MTLB
 * buffer with modernized LLVM 5.0+ bitcode, explicit MDSZ, updated OFFT, and
 * recomputed SHA-256 HASH tags.
 *
 * Returns:
 *   1 if upgraded (*out_buf and *out_len set; caller must free(*out_buf))
 *   0 if no upgrade needed (modern MTLB or non-MTLB data)
 *  -1 on error (caller should fall back to original data)
 */
int mtlb_upgrade_llvm35(const uint8_t *data, size_t len, uint8_t **out_buf, size_t *out_len);

/* Upgrade a single LLVM 3.5 bitcode module (wrapped or raw). Returns 1/0/-1. */
int bc_upgrade_llvm35(const uint8_t *data, size_t len, uint8_t **out_buf, size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* MTLB_LLVM35_UPGRADE_H */
