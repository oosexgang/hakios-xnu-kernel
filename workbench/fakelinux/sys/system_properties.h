/*
 * As much of Android's <sys/system_properties.h> as darwin-launcher asks for, for the build machine
 * (workbench/gsi_tree_test.c, gsi_thermal_test.c and gsi_display_test.c answer)
 */
#ifndef FAKE_SYS_SYSTEM_PROPERTIES_H
#define FAKE_SYS_SYSTEM_PROPERTIES_H

#include <stdint.h>
#include <time.h>

#define PROP_NAME_MAX   32
#define PROP_VALUE_MAX  92

typedef struct prop_info prop_info;

int __system_property_get(const char *name, char *value);
int __system_property_set(const char *name, const char *value);
int __system_property_foreach(void (*each)(const prop_info *pi, void *cookie), void *cookie);
void __system_property_read_callback(const prop_info *pi, void (*callback)(void *cookie, const char *name,
    const char *value, uint32_t serial), void *cookie);
int __system_property_wait(const prop_info *pi, uint32_t old, uint32_t *serial, const struct timespec *within);

#endif
