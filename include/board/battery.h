/*
 * How the battery is, as whoever knows says it: the audio DSP's battery manager (bsd/dev/board/adsp.c, with adsp=1), or the charger's
 * state that the loader shares. It is handed to bsd/dev/board/battery.c, which keeps it for the sysctls kern.darwin.battery_* and passes
 * it on to iokit/Kernel/BoardBattery.cpp, the power source that Darwin reads.
 */
#ifndef _SYS_BOARD_BATTERY_H_
#define _SYS_BOARD_BATTERY_H_

#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>

struct darwin_battery_state {
	int32_t percent_hundredths;     /* the charge, 0..10000 */
	int32_t voltage_uv;
	int32_t current_ua;             /* more than 0 while the battery takes charge */
	int32_t temperature_hundredths; /* of a degree Celsius */
	int32_t present;                /* 1 if there is a battery */
	int32_t external;               /* 1 if a charger or a computer is on the USB port */
	int32_t status;                 /* Linux's POWER_SUPPLY_STATUS_*: 1 charging, 2 discharging, 3 not charging, 4 full */
	int32_t charge_uah, full_uah, design_uah, cycles;      /* 0 when not known (yet) */
	int32_t usb_type;               /* Linux's POWER_SUPPLY_USB_TYPE_*: 1 a computer's port, 2 a charger, ... */
	int32_t usb_voltage_uv, usb_current_ua;                 /* what the port gives */
	/*
	 * The minutes until the battery is empty (with no charger), and until it is full (while it takes charge): -1 not
	 * known or not what is happening, -2 nothing to be said of it (battery_time=0). battery.c works them out and
	 * writes them: what a source leaves here is not looked at.
	 */
	int32_t minutes_to_empty, minutes_to_full;
};

#ifdef KERNEL
__BEGIN_DECLS
/* For whoever knows: a reading, and that there will be no more of them (the last word is then not shown as now). */
void darwin_battery_report(const struct darwin_battery_state *state);
void darwin_battery_source_lost(const char *why);

/* The battery's temperature in C, -273 while it is not known; and whether it was known in this run and is no longer reported. */
int darwin_battery_temperature(void);
bool darwin_battery_went_quiet(void);

/* iokit/Kernel/BoardBattery.cpp: with every reading; the first one makes the service. One caller at a time. */
void DarwinBatteryReport(const struct darwin_battery_state *state);
__END_DECLS
#endif

#endif /* _SYS_BOARD_BATTERY_H_ */
