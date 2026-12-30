/*
 * WCN7850 Wi-Fi 7 (PCIe0 / MHI / BHI / BHIe / QRTR / ath12k) on SM8650 (drivers/board/wifi_wcn7850.c),
 * delegated to by drivers/board/wifi.c when the board lists "wifi-wcn7850".
 */
#ifndef _HAKIOS_WIFI_WCN7850_H
#define _HAKIOS_WIFI_WCN7850_H

#include <stdbool.h>
#include <stdint.h>

#if defined(HAKIOS_MMIO_TEST)

static inline void hakios_wcn7850_init(void) { }
static inline void hakios_wcn7850_stop(void) { }
static inline void hakios_wcn7850_quiesce(void) { }
static inline bool hakios_wcn7850_radio_window(uint64_t *physical, uint64_t *size) { (void)physical; (void)size; return false; }
static inline bool hakios_wcn7850_radio_map(uint64_t physical, uint64_t size, unsigned long long *address) { (void)physical; (void)size; (void)address; return false; }
static inline bool hakios_wcn7850_powered(void) { return false; }
static inline bool hakios_wcn7850_rpmh_bcm(const char *name, uint32_t value) { (void)name; (void)value; return false; }
static inline bool hakios_wcn7850_link_up(void) { return false; }
static inline bool hakios_wcn7850_radio_address(uint8_t *address) { (void)address; return false; }
static inline const uint8_t *hakios_wcn7850_driver_file(const char *name, uint64_t *size) { (void)name; (void)size; return NULL; }

#else

void hakios_wcn7850_init(void);
void hakios_wcn7850_stop(void);
void hakios_wcn7850_quiesce(void);
bool hakios_wcn7850_radio_window(uint64_t *physical, uint64_t *size);
bool hakios_wcn7850_radio_map(uint64_t physical, uint64_t size, unsigned long long *address);
bool hakios_wcn7850_powered(void);
bool hakios_wcn7850_rpmh_bcm(const char *name, uint32_t value);
bool hakios_wcn7850_link_up(void);
bool hakios_wcn7850_radio_address(uint8_t *address);
const uint8_t *hakios_wcn7850_driver_file(const char *name, uint64_t *size);

/* Shared helpers in drivers/board/wifi.c */
int hakios_wifi_say(const char *format, ...);
int hakios_wifi_tell(const char *format, ...);
uint32_t hakios_wifi_option(const char *name);
void hakios_wifi_set_whole(bool is_whole, bool is_quiet);
void hakios_wifi_set_leaving(bool is_leaving);
void hakios_wifi_say_kept_lines(void);
void hakios_wifi_join_given(uint64_t began);

#endif /* HAKIOS_MMIO_TEST */
#endif /* _HAKIOS_WIFI_WCN7850_H */
