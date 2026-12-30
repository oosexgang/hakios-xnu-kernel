/*
 * Adreno 750 (SM8650, chip id 0x43051401) backend for bsd/dev/board/adreno.c.
 */
#ifndef _HAKIOS_ADRENO_A750_H
#define _HAKIOS_ADRENO_A750_H

#include <stdbool.h>
#include <stdint.h>

#if defined(HAKIOS_MMIO_TEST)
static inline void adreno_a750_init(void) { }
static inline void adreno_a750_stop(void) { }
static inline void adreno_a750_quiesce(void) { }
static inline void adreno_a750_minute(void) { }
static inline uint32_t adreno_a750_core_mhz(void) { return 0; }
static inline bool adreno_a750_gpu_ready(void) { return false; }
static inline bool adreno_a750_gpu_parameter(uint32_t which __unused, uint64_t *value __unused) { return false; }
static inline bool adreno_a750_gpu_map(uint64_t address __unused, uint64_t phys __unused, bool read_only __unused) { return false; }
static inline void adreno_a750_gpu_mapped(void) { }
static inline bool adreno_a750_gpu_unmap(uint64_t address __unused, uint64_t size __unused) { return false; }
static inline void adreno_a750_gpu_to_memory(void *start __unused, uint64_t size __unused) { }
static inline uint32_t adreno_a750_gpu_submit(const uint64_t *addresses __unused, const uint32_t *words __unused,
    uint32_t count __unused) { return 0; }
static inline bool adreno_a750_gpu_done(uint32_t fence __unused) { return false; }
static inline uint32_t adreno_a750_gpu_last(void) { return 0; }
static inline void adreno_a750_gpu_worked(uint64_t *microseconds __unused, uint32_t *submissions __unused,
    uint32_t by[7] __unused) { }
static inline void adreno_a750_gpu_report(const char *why __unused) { }
static inline void adreno_a750_gpu_ib(uint64_t ib[2] __unused) { }
static inline bool adreno_a750_gpu_recover(void) { return false; }
static inline void adreno_a750_gpu_stop(void) { }
static inline void adreno_a750_gpu_dcvs(void) { }
#else
void adreno_a750_init(void);
void adreno_a750_stop(void);
void adreno_a750_quiesce(void);
void adreno_a750_minute(void);
uint32_t adreno_a750_core_mhz(void);
bool adreno_a750_gpu_ready(void);
bool adreno_a750_gpu_parameter(uint32_t which, uint64_t *value);
bool adreno_a750_gpu_map(uint64_t address, uint64_t phys, bool read_only);
void adreno_a750_gpu_mapped(void);
bool adreno_a750_gpu_unmap(uint64_t address, uint64_t size);
void adreno_a750_gpu_to_memory(void *start, uint64_t size);
uint32_t adreno_a750_gpu_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count);
bool adreno_a750_gpu_done(uint32_t fence);
uint32_t adreno_a750_gpu_last(void);
void adreno_a750_gpu_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7]);
void adreno_a750_gpu_report(const char *why);
void adreno_a750_gpu_ib(uint64_t ib[2]);
bool adreno_a750_gpu_recover(void);
void adreno_a750_gpu_stop(void);
void adreno_a750_gpu_dcvs(void);
#endif

#endif /* _HAKIOS_ADRENO_A750_H */
