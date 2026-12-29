/*
 * What the files of the Wi-Fi driver have of each other. The radio of a WCN6750 is two processors' work: its firmware runs on a DSP of
 * the SoC, and Linux's ath11k, built as one object (makedefs/lx), drives it from here.
 *
 *   bsd/dev/board/net/wifi.c          the DSP started and linked, its supplies and pins
 *   bsd/dev/board/net/wifi_memory.c   what the radio sees of memory, and how it raises its interrupts
 *   bsd/dev/board/net/wifi_log.c      what all of these say
 *   bsd/dev/board/net/wifi_files.c    what the phone gives its radio: the calibration, the address, the network
 *   bsd/dev/board/net/wlfw.c          the exchange with the firmware's service, where ath11k does not make it itself
 *   bsd/dev/board/net/lx.c            the kernel's side of ath11k's object, and the link behind en0
 *   bsd/dev/board/net/sta.c           the station: a network joined and kept (sys/board/sta.h)
 *   bsd/dev/board/net/apple80211.c    that station as Darwin's Wi-Fi daemon sees it
 */
#ifndef DARWIN_WIFI_H
#define DARWIN_WIFI_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>

/* ---- bsd/dev/board/net/wifi_log.c ---- */

/* A line of the driver's log, which with wifi=1 is shown only if the radio does not come up; and one that is said all the same. */
extern int darwin_wifi_say(const char *format, ...) __printflike(1, 2);
extern int darwin_wifi_tell(const char *format, ...) __printflike(1, 2);
/* From here on the lines of the first kind are kept; whether they are; and the last of them into the log after all, which ends it. */
extern void darwin_wifi_log_keep(void);
extern bool darwin_wifi_log_kept(void);
extern void darwin_wifi_log_show_kept(void);
/* On the way back to the loader: no lock is taken any more, and the kernel's own log is not written. */
extern void darwin_wifi_log_leave(void);

/* ---- bsd/dev/board/net/wifi.c ---- */

/* A boot argument's number; not given, what wifi=1 stands for; else 0. */
extern uint32_t darwin_wifi_option(const char *name);
/* The DSP that runs the radio's firmware has been started, and has a link. */
extern bool darwin_wifi_dsp_is_up(void);
/* Where its registers may be; false: not known. */
extern bool darwin_wifi_radio_window(uint64_t *physical, uint64_t *size);
/* Time for the loader to note what is about to be tried, in a run that goes step by step. */
extern void darwin_wifi_pause(void);

/* ---- bsd/dev/board/net/wifi_memory.c ---- */

/* Memory of ours shown to the radio, and at which address it sees it. */
extern bool darwin_wifi_radio_map(uint64_t physical, uint64_t size, unsigned long long *address);
/* Where it writes, and what, to raise an interrupt of its, and the GIC's number of the first. */
extern bool darwin_wifi_radio_msi(unsigned long long *address, uint32_t *data, uint32_t *first_spi);
/* wifi_smmu=1: its stream looked for in the SMMU; and =2 without a driver: a context taken for it, and given back. */
extern void darwin_wifi_memory_look(void);
extern void darwin_wifi_memory_try(void);
/* What the SMMU has refused it so far, said. */
extern void darwin_wifi_memory_faults(void);
/* Its stream sent to fault, the match left: for a processor of its that could not be stopped. */
extern void darwin_wifi_memory_refuse(void);
/* All of it given back, if there is anything; LEAVING: on the way back to the loader, where no lock is taken. */
extern void darwin_wifi_memory_off(bool leaving);

/* ---- bsd/dev/board/net/wifi_files.c ---- */

/* Which board the radio says it is on, and then this phone's data for it: its calibration, or the regulatory database. */
extern void darwin_wifi_board_id(uint32_t id);
extern const uint8_t *darwin_wifi_calibration(bool regulatory, const char **name, uint64_t *size);
/* A file by the name Linux has for it. */
extern const uint8_t *darwin_wifi_driver_file(const char *name, uint64_t *size);
/* Its own address (six bytes), if it was given one. */
extern bool darwin_wifi_radio_address(uint8_t *address);
/* The network to join: name and passphrase, the buffers' sizes in and the lengths out. */
extern bool darwin_wifi_network(uint8_t *name, unsigned *name_length, uint8_t *passphrase, unsigned *passphrase_length);

/* ---- bsd/dev/board/net/wlfw.c: step 15 of wifi_step=N ---- */

extern bool darwin_wlfw_exchange(uint32_t step);
/* ... what it learnt for step 16, */
extern bool darwin_wlfw_registers(uint64_t *address, uint32_t *size, bool *mission);
/* ... and its end, before the DSP is stopped. */
extern void darwin_wlfw_stop(uint32_t step);

/* ---- bsd/dev/board/net/lx.c ---- */

/* Before all else: the memory the radio will be shown, taken. 0 or an errno. */
extern int darwin_lx_prepare(void);
/* en0 made on the radio at once, if the kernel was given its address. */
extern void darwin_lx_net_early(void);
/* ath11k brought up on the radio as far as it is built, 0 or an errno; and down again, if it stayed up (a network joined). */
extern int darwin_lx_start(void);
extern void darwin_lx_stop(void);

#endif /* DARWIN_WIFI_H */
